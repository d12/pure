class UsersController < ActionController::API
  def show
    user = User.find_by(id: params[:id])
    return render(json: { error: "not found" }, status: :not_found) unless user
    render json: { id: user.id, name: user.name, email: user.email, created: user.created }
  end

  def hello
    render plain: "Hello, world!"
  end
end
